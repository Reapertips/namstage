#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"

CMAKE_VERSION="$(python3 -c '
import pathlib, re, sys
cmake_txt = pathlib.Path(sys.argv[1]).read_text(encoding="utf-8")
ids_txt = pathlib.Path(sys.argv[2]).read_text(encoding="utf-8")
m_cmake = re.search(r"project\s*\(\s*RT_Amp\s+VERSION\s+([0-9]+\.[0-9]+\.[0-9]+)", cmake_txt)
m_ids = re.search(r"kPluginVersion\s*=\s*\"([0-9]+\.[0-9]+\.[0-9]+)\"", ids_txt)
if not m_cmake:
    sys.exit("Could not parse project(RT_Amp VERSION ...) from CMakeLists.txt")
if not m_ids:
    sys.exit("Could not parse kPluginVersion from src/plugin/rt_amp_ids.h")
if m_cmake.group(1) != m_ids.group(1):
    sys.exit(f"Version mismatch: CMakeLists.txt={m_cmake.group(1)} vs rt_amp_ids.h={m_ids.group(1)}")
print(m_cmake.group(1))
' "$REPO_ROOT/CMakeLists.txt" "$REPO_ROOT/src/plugin/rt_amp_ids.h")"

VERSION="${NAMSTAGE_VERSION:-$CMAKE_VERSION}"

OTIS_ROOT="/Volumes/OTIS/Claude Outputs/Reapertips/RT Amp"
if [ -n "${RT_AMP_BUILD_ROOT:-}" ]; then
  BUILD_ROOT="$RT_AMP_BUILD_ROOT"
elif [ -d "$OTIS_ROOT" ]; then
  BUILD_ROOT="$OTIS_ROOT/build"
else
  BUILD_ROOT="$REPO_ROOT/build"
fi
if [ -n "${RT_AMP_OUTPUT_DIR:-}" ]; then
  OUTPUT_DIR="$RT_AMP_OUTPUT_DIR"
elif [ -d "$OTIS_ROOT" ]; then
  OUTPUT_DIR="$OTIS_ROOT"
else
  OUTPUT_DIR="$REPO_ROOT/dist/macos"
fi
UNIV_DIR="$BUILD_ROOT/universal"

SKIP_UNIVERSAL_BUILD="${SKIP_UNIVERSAL_BUILD:-0}"
QUICK="${QUICK:-0}"
APP_SIGN_IDENTITY="${MACOS_APP_SIGN_IDENTITY:--}"
PKG_SIGN_IDENTITY="${MACOS_PKG_SIGN_IDENTITY:-}"
NOTARY_PROFILE="${MACOS_NOTARY_PROFILE:-}"

if [ "$SKIP_UNIVERSAL_BUILD" != "1" ]; then
  if [ "$QUICK" = "1" ]; then
    BUILD_TESTS=0 bash "$SCRIPT_DIR/build_macos_universal.sh"
  else
    bash "$SCRIPT_DIR/build_macos_universal.sh"
  fi
fi

APP_BUNDLE="$UNIV_DIR/NamStage.app"
VST3_BUNDLE="$UNIV_DIR/NamStage.vst3"
CLAP_BUNDLE="$UNIV_DIR/NamStage.clap"

for BUNDLE in "$APP_BUNDLE" "$VST3_BUNDLE" "$CLAP_BUNDLE"; do
  if [ ! -d "$BUNDLE" ]; then
    echo "ERROR: Missing universal bundle at $BUNDLE" >&2
    exit 1
  fi
  codesign --verify --deep --strict "$BUNDLE"
done

mkdir -p "$OUTPUT_DIR" "$BUILD_ROOT/installer_stage"
STAGE_DIR="$BUILD_ROOT/installer_stage/run-$$"
mkdir -p "$STAGE_DIR/components" "$STAGE_DIR/resources" "$STAGE_DIR/dmg_root"

build_component_pkg() {
  local src_bundle="$1"
  local bundle_name="$2"
  local pkg_id="$3"
  local install_loc="$4"
  local out_pkg="$5"
  local tag="$6"

  local comp_root="$STAGE_DIR/root_${tag}"
  local comp_plist="$STAGE_DIR/comp_${tag}.plist"
  mkdir -p "$comp_root"
  ditto "$src_bundle" "$comp_root/$bundle_name"
  touch "$comp_root/$bundle_name"

  pkgbuild --analyze --root "$comp_root" "$comp_plist" >/dev/null
  python3 -c '
import plistlib, sys
p = sys.argv[1]
with open(p, "rb") as f:
    entries = plistlib.load(f)
if not entries:
    sys.exit(f"No bundles analyzed in {p}")
for entry in entries:
    entry["BundleIsRelocatable"] = False
    entry["BundleHasStrictIdentifier"] = True
    entry["BundleIsVersionChecked"] = False
    entry["BundleOverwriteAction"] = "upgrade"
with open(p, "wb") as f:
    plistlib.dump(entries, f)
' "$comp_plist"

  pkgbuild \
    --root "$comp_root" \
    --component-plist "$comp_plist" \
    --identifier "$pkg_id" \
    --version "$VERSION" \
    --install-location "$install_loc" \
    "$out_pkg" >/dev/null
}

echo "=== [1/5] Building non-relocatable component packages ==="
build_component_pkg "$APP_BUNDLE" "NamStage.app" "com.reapertips.namstage.standalone.pkg" "/Applications" "$STAGE_DIR/components/NamStage-Standalone.pkg" "standalone"
build_component_pkg "$VST3_BUNDLE" "NamStage.vst3" "com.reapertips.namstage.vst3.pkg" "/Library/Audio/Plug-Ins/VST3" "$STAGE_DIR/components/NamStage-VST3.pkg" "vst3"
build_component_pkg "$CLAP_BUNDLE" "NamStage.clap" "com.reapertips.namstage.clap.pkg" "/Library/Audio/Plug-Ins/CLAP" "$STAGE_DIR/components/NamStage-CLAP.pkg" "clap"

echo "=== [2/5] Staging installer resources & distribution.xml ==="
render_template() {
  local src="$1"
  local dst="$2"
  local app_kb="${3:-0}"
  local vst3_kb="${4:-0}"
  local clap_kb="${5:-0}"
  python3 -c '
import pathlib, sys
src, dst, ver, app_kb, vst3_kb, clap_kb = sys.argv[1:7]
text = pathlib.Path(src).read_text(encoding="utf-8")
text = (
    text.replace("@VERSION@", ver)
        .replace("@APP_KB@", app_kb)
        .replace("@VST3_KB@", vst3_kb)
        .replace("@CLAP_KB@", clap_kb)
)
pathlib.Path(dst).write_text(text, encoding="utf-8")
' "$src" "$dst" "$VERSION" "$app_kb" "$vst3_kb" "$clap_kb"
}

render_template "$REPO_ROOT/installer/macos/resources/welcome.html" "$STAGE_DIR/resources/welcome.html"
render_template "$REPO_ROOT/installer/macos/resources/eula.html" "$STAGE_DIR/resources/eula.html"
render_template "$REPO_ROOT/installer/macos/resources/conclusion.html" "$STAGE_DIR/resources/conclusion.html"
sips -s format png -z 128 128 "$REPO_ROOT/assets/AppIcon.icns" --out "$STAGE_DIR/resources/background.png" >/dev/null

APP_KB="$(du -sk "$APP_BUNDLE" | awk '{print $1}')"
VST3_KB="$(du -sk "$VST3_BUNDLE" | awk '{print $1}')"
CLAP_KB="$(du -sk "$CLAP_BUNDLE" | awk '{print $1}')"
render_template "$REPO_ROOT/installer/macos/distribution.xml.in" "$STAGE_DIR/distribution.xml" "$APP_KB" "$VST3_KB" "$CLAP_KB"

FINAL_PKG="$OUTPUT_DIR/NamStage-${VERSION}-macOS.pkg"
FINAL_DMG="$OUTPUT_DIR/NamStage-${VERSION}-macOS.dmg"

trash_if_exists() {
  local target="$1"
  if [ -e "$target" ]; then
    if command -v trash >/dev/null 2>&1; then
      trash "$target"
    else
      mv "$target" "$STAGE_DIR/prev_$(basename "$target").$$"
    fi
  fi
}

echo "=== [3/5] Building Distribution .pkg ==="
trash_if_exists "$FINAL_PKG"
PB_ARGS=(
  --distribution "$STAGE_DIR/distribution.xml"
  --resources "$STAGE_DIR/resources"
  --package-path "$STAGE_DIR/components"
)
if [ -n "$PKG_SIGN_IDENTITY" ]; then
  PB_ARGS+=(--sign "$PKG_SIGN_IDENTITY" --timestamp)
fi
productbuild "${PB_ARGS[@]}" "$FINAL_PKG"

echo "=== [4/5] Building compressed .dmg ==="
cp "$FINAL_PKG" "$STAGE_DIR/dmg_root/Install NamStage ${VERSION}.pkg"
if [ -f "$REPO_ROOT/docs/NamStage User Guide.pdf" ]; then
  cp "$REPO_ROOT/docs/NamStage User Guide.pdf" "$STAGE_DIR/dmg_root/NamStage User Guide.pdf"
fi
render_template "$REPO_ROOT/installer/macos/README.txt.in" "$STAGE_DIR/dmg_root/README.txt"
mkdir -p "$STAGE_DIR/dmg_root/Extras"
cp "$REPO_ROOT/installer/macos/Uninstall NamStage.command" "$STAGE_DIR/dmg_root/Extras/Uninstall NamStage.command"
chmod +x "$STAGE_DIR/dmg_root/Extras/Uninstall NamStage.command"
cp "$REPO_ROOT/LICENSE" "$STAGE_DIR/dmg_root/Extras/LICENSE"
cp "$REPO_ROOT/EULA.txt" "$STAGE_DIR/dmg_root/Extras/EULA.txt"
cp "$REPO_ROOT/THIRD_PARTY_NOTICES.md" "$STAGE_DIR/dmg_root/Extras/THIRD_PARTY_NOTICES.md"
cp "$REPO_ROOT/assets/ASSETS_LICENSES.md" "$STAGE_DIR/dmg_root/Extras/ASSETS_LICENSES.md"

trash_if_exists "$FINAL_DMG"
hdiutil create \
  -volname "NamStage ${VERSION}" \
  -srcfolder "$STAGE_DIR/dmg_root" \
  -ov \
  -format UDZO \
  -imagekey zlib-level=9 \
  "$FINAL_DMG" >/dev/null

if [ -n "$APP_SIGN_IDENTITY" ] && [ "$APP_SIGN_IDENTITY" != "-" ]; then
  codesign --force --timestamp --sign "$APP_SIGN_IDENTITY" "$FINAL_DMG"
fi

if [ -n "$NOTARY_PROFILE" ] && [ -n "$PKG_SIGN_IDENTITY" ] && [ -n "$APP_SIGN_IDENTITY" ] && [ "$APP_SIGN_IDENTITY" != "-" ]; then
  echo "=== [4b/5] Notarizing & stapling .pkg and .dmg ==="
  xcrun notarytool submit "$FINAL_PKG" --keychain-profile "$NOTARY_PROFILE" --wait
  xcrun stapler staple "$FINAL_PKG"
  xcrun notarytool submit "$FINAL_DMG" --keychain-profile "$NOTARY_PROFILE" --wait
  xcrun stapler staple "$FINAL_DMG"
fi

echo "=== [5/5] Verifying .pkg & .dmg ==="
installer -pkginfo -pkg "$FINAL_PKG"

CHOICES_PLIST="$STAGE_DIR/choices.plist"
installer -showChoicesXML -pkg "$FINAL_PKG" -target / > "$CHOICES_PLIST"
python3 -c '
import plistlib, sys
with open(sys.argv[1], "rb") as f:
    data = plistlib.load(f)
found = {}
def walk(items):
    for item in items:
        cid = item.get("choiceIdentifier")
        if cid:
            found[cid] = {
                "selected": item.get("choiceIsSelected") == 1,
                "visible": bool(item.get("choiceIsVisible")),
                "enabled": bool(item.get("choiceIsEnabled")),
            }
        if "childItems" in item:
            walk(item["childItems"])
walk(data)
expected = ["choice_standalone", "choice_vst3", "choice_clap"]
for cid in expected:
    st = found.get(cid)
    if not st or not st["selected"] or not st["visible"] or not st["enabled"]:
        sys.exit(f"Missing or invalid choice {cid}: {st}")
print("Verified Customize choices:", ", ".join(expected))
' "$CHOICES_PLIST"

EXPANDED_DIR="$STAGE_DIR/expanded"
pkgutil --expand-full "$FINAL_PKG" "$EXPANDED_DIR"

if grep -rn "<relocate>" "$EXPANDED_DIR"/*/PackageInfo; then
  echo "ERROR: Found <relocate> tag in expanded PackageInfo" >&2
  exit 1
fi
grep -q 'hostArchitectures="arm64,x86_64"' "$EXPANDED_DIR/Distribution"
grep -q 'os-version min="11.0"' "$EXPANDED_DIR/Distribution"

EXPANDED_APP="$EXPANDED_DIR/NamStage-Standalone.pkg/Payload/NamStage.app"
EXPANDED_VST3="$EXPANDED_DIR/NamStage-VST3.pkg/Payload/NamStage.vst3"
EXPANDED_CLAP="$EXPANDED_DIR/NamStage-CLAP.pkg/Payload/NamStage.clap"

for BIN in \
  "$EXPANDED_APP/Contents/MacOS/NamStage" \
  "$EXPANDED_APP/Contents/Helpers/namstage_vst3_scanner" \
  "$EXPANDED_VST3/Contents/MacOS/NamStage" \
  "$EXPANDED_CLAP/Contents/MacOS/NamStage"; do
  if [ ! -f "$BIN" ]; then
    echo "ERROR: Missing expanded payload binary: $BIN" >&2
    exit 1
  fi
  INFO="$(lipo -info "$BIN")"
  if [[ "$INFO" != *"arm64"* ]] || [[ "$INFO" != *"x86_64"* ]]; then
    echo "ERROR: Expanded binary is not universal: $INFO" >&2
    exit 1
  fi
done

for BUNDLE in "$EXPANDED_APP" "$EXPANDED_VST3" "$EXPANDED_CLAP"; do
  codesign --verify --deep --strict "$BUNDLE"
done

hdiutil verify "$FINAL_DMG"

if command -v trash >/dev/null 2>&1; then
  trash "$STAGE_DIR"
fi

echo ""
echo "macOS Universal Installer ready:"
ls -lh "$FINAL_PKG" "$FINAL_DMG"
shasum -a 256 "$FINAL_PKG" "$FINAL_DMG"
