#!/usr/bin/env bash
set -euo pipefail

echo "========================================"
echo "  NamStage (Reapertips) - Uninstaller"
echo "========================================"
echo ""

TARGETS=(
  "/Applications/NamStage.app"
  "/Library/Audio/Plug-Ins/VST3/NamStage.vst3"
  "/Library/Audio/Plug-Ins/CLAP/NamStage.clap"
  "$HOME/Library/Audio/Plug-Ins/VST3/NamStage.vst3"
  "$HOME/Library/Audio/Plug-Ins/CLAP/NamStage.clap"
  "/Library/Audio/Plug-Ins/VST3/RT Amp.vst3"
  "/Library/Audio/Plug-Ins/CLAP/RT Amp.clap"
  "$HOME/Library/Audio/Plug-Ins/VST3/RT Amp.vst3"
  "$HOME/Library/Audio/Plug-Ins/CLAP/RT Amp.clap"
)

PKG_IDS=(
  "com.reapertips.namstage.standalone.pkg"
  "com.reapertips.namstage.vst3.pkg"
  "com.reapertips.namstage.clap.pkg"
  "com.reapertips.rt-amp.vst3.pkg"
  "com.reapertips.rt-amp.clap.pkg"
)

FOUND=()
for path in "${TARGETS[@]}"; do
  if [ -e "$path" ]; then
    FOUND+=("$path")
  fi
done

if [ "${#FOUND[@]}" -eq 0 ]; then
  echo "No NamStage or legacy RT Amp bundles were found."
  echo ""
  read -r -p "Press Return to close..."
  exit 0
fi

echo "The following items will be removed:"
for path in "${FOUND[@]}"; do
  echo "  - $path"
done
echo ""
echo "Your user data, presets, and NAM captures in:"
echo "  $HOME/Library/Application Support/Reapertips/NamStage"
echo "  $HOME/Library/Audio/Presets/Reapertips/NamStage"
echo "will be kept."
echo ""

read -r -p "Continue? [y/N] " REPLY
if [[ ! "$REPLY" =~ ^[Yy]$ ]]; then
  echo "Cancelled."
  read -r -p "Press Return to close..."
  exit 0
fi

echo ""
for path in "${FOUND[@]}"; do
  echo "Removing $path ..."
  if [[ "$path" == "$HOME/"* ]]; then
    rm -rf "$path"
  else
    sudo rm -rf "$path"
  fi
done

for pkg_id in "${PKG_IDS[@]}"; do
  if pkgutil --pkg-info "$pkg_id" >/dev/null 2>&1; then
    sudo pkgutil --forget "$pkg_id" >/dev/null
  fi
done

echo ""
echo "Done! NamStage has been uninstalled."
echo ""
read -r -p "Press Return to close..."
