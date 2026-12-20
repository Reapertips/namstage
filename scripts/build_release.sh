#!/usr/bin/env bash
set -euo pipefail

# Unified 100% local release packager for NamStage (macOS Universal + Windows x64 + Linux x86_64 via UTM).
# Zero GitHub Actions minutes. Never launches REAPER GUI on Mac Studio.
#
# Usage:
#   bash scripts/build_release.sh --fast          # Fast incremental installers (macOS + Windows + Linux, skips tests)
#   bash scripts/build_release.sh --final         # Full public-release QA gate + all 5 release artifacts
#   bash scripts/build_release.sh --fast --macos-only
#   bash scripts/build_release.sh --fast --windows-only
#   bash scripts/build_release.sh --fast --linux-only
#   bash scripts/build_release.sh --final --skip-linux
#   bash scripts/build_release.sh --final --clean

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
OTIS_ROOT="/Volumes/OTIS/Claude Outputs/Reapertips/RT Amp"
BUILD_ROOT="${RT_AMP_BUILD_ROOT:-$OTIS_ROOT/build}"
OUTPUT_DIR="${RT_AMP_OUTPUT_DIR:-$OTIS_ROOT}"
TOOLS_DIR="${RT_AMP_TOOLS_DIR:-$OTIS_ROOT/tools}"

MODE="fast"
DO_MACOS=1
DO_WINDOWS=1
DO_LINUX=1
CLEAN_FLAG=0

for arg in "$@"; do
  case "$arg" in
    --fast) MODE="fast" ;;
    --final) MODE="final" ;;
    --macos-only) DO_WINDOWS=0; DO_LINUX=0 ;;
    --windows-only) DO_MACOS=0; DO_LINUX=0 ;;
    --linux-only) DO_MACOS=0; DO_WINDOWS=0 ;;
    --skip-linux) DO_LINUX=0 ;;
    --clean) CLEAN_FLAG=1 ;;
    -h|--help)
      sed -n '3,14p' "$0"
      exit 0
      ;;
    *)
      echo "Unknown option: $arg" >&2
      exit 1
      ;;
  esac
done

VERSION="$(python3 -c '
import re, sys
txt = open(sys.argv[1]).read()
m = re.search(r"project\s*\(\s*RT_Amp\s+VERSION\s+([0-9]+\.[0-9]+\.[0-9]+)", txt)
assert m, "Version not found"
print(m.group(1))
' "$REPO_ROOT/CMakeLists.txt")"

echo "============================================================"
echo " NamStage v${VERSION} Local Release Builder (mode=${MODE})"
echo " Outputs: ${OUTPUT_DIR}"
echo "============================================================"

if [ "$DO_MACOS" = "1" ]; then
  if [ "$MODE" = "final" ]; then
    echo "=== [macOS 1/4] Factory IR Phase Alignment Gate ==="
    python3 "$REPO_ROOT/scripts/pack_factory_assets.py"

    echo "=== [macOS 2/4] Universal macOS Build (arm64 + x86_64) ==="
    nice -n 10 bash "$SCRIPT_DIR/build_macos_universal.sh"

    echo "=== [macOS 3/4] Headless QA Gate (isolated APFS HOME, zero GUI windows) ==="
    TEST_HOME="$HOME/Library/Caches/NamStageBuildTestHome"
    mkdir -p "$TEST_HOME/Library/Preferences"
    env HOME="$TEST_HOME" "$BUILD_ROOT/arm64/rt_amp_dep_smoke"
    arch -x86_64 env HOME="$TEST_HOME" "$BUILD_ROOT/x86_64/rt_amp_dep_smoke"
    env HOME="$TEST_HOME" "$BUILD_ROOT/arm64/rt_amp_dsp_tests"
    arch -x86_64 env HOME="$TEST_HOME" "$BUILD_ROOT/x86_64/rt_amp_dsp_tests"
    env HOME="$TEST_HOME" "$BUILD_ROOT/arm64/rt_amp_looper_tests"
    env HOME="$TEST_HOME" "$BUILD_ROOT/arm64/rt_amp_community_tests"
    env HOME="$TEST_HOME" "$BUILD_ROOT/arm64/rt_amp_ui_snapshots"
    env HOME="$TEST_HOME" "$BUILD_ROOT/arm64/rt_amp_calibrate" --verify
    if [ -x "$TOOLS_DIR/clap-validator" ]; then
      env HOME="$TEST_HOME" "$TOOLS_DIR/clap-validator" validate \
        -x "^(preset-discovery-(crawl|load)|param-default-values)$" \
        "$BUILD_ROOT/universal/NamStage.clap"
    fi

    echo "=== [macOS 4/4] Packaging .pkg + .dmg ==="
    SKIP_UNIVERSAL_BUILD=1 nice -n 10 bash "$SCRIPT_DIR/build_macos_installer.sh"
  else
    echo "=== [macOS Fast] Incremental Universal Build + .pkg + .dmg ==="
    QUICK=1 nice -n 10 bash "$SCRIPT_DIR/build_macos_installer.sh"
  fi
fi

if [ "$DO_WINDOWS" = "1" ]; then
  WIN_ENV=()
  if [ "$MODE" = "fast" ]; then
    WIN_ENV+=(QUICK=1)
  fi
  if [ "$CLEAN_FLAG" = "1" ]; then
    WIN_ENV+=(CLEAN=1)
  fi
  echo "=== [Windows ${MODE}] Building x64 Installer + Portable ZIP via UTM ==="
  nice -n 10 env "${WIN_ENV[@]}" bash "$SCRIPT_DIR/build_windows_utm.sh"
fi

if [ "$DO_LINUX" = "1" ]; then
  LIN_ENV=()
  if [ "$MODE" = "fast" ]; then
    LIN_ENV+=(QUICK=1 USE_WORKTREE=1)
  fi
  echo "=== [Linux ${MODE}] Building x86_64 Tarball via UTM ==="
  nice -n 10 env "${LIN_ENV[@]}" bash "$SCRIPT_DIR/build_linux_utm.sh"
fi

echo ""
echo "============================================================"
echo " Final Artifacts & SHA-256 Checksums (v${VERSION})"
echo "============================================================"
ARTIFACTS=()
[ "$DO_MACOS" = "1" ] && ARTIFACTS+=("$OUTPUT_DIR/NamStage-${VERSION}-macOS.pkg" "$OUTPUT_DIR/NamStage-${VERSION}-macOS.dmg")
[ "$DO_WINDOWS" = "1" ] && ARTIFACTS+=("$OUTPUT_DIR/NamStage-Setup-${VERSION}-x64.exe" "$OUTPUT_DIR/NamStage-Windows-v${VERSION}.zip")
[ "$DO_LINUX" = "1" ] && ARTIFACTS+=("$OUTPUT_DIR/NamStage-Linux-v${VERSION}-x86_64.tar.gz")
ls -lh "${ARTIFACTS[@]}"
shasum -a 256 "${ARTIFACTS[@]}"
