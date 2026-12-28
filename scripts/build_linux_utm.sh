#!/usr/bin/env bash
set -euo pipefail

# Local Linux x86_64 build & packaging via UTM VM "Linux REAPER" (SSH on 127.0.0.1:2222).
# Builds Standalone (X11/ALSA), CLAP, VST3, and namstage_vst3_scanner x86_64 release artifacts,
# optionally runs native arm64 headless tests inside the VM, packages the tarball matching
# previous releases, and pulls it to /Volumes/OTIS/Claude Outputs/Reapertips/RT Amp/.
#
# Usage:
#   bash scripts/build_linux_utm.sh            # Full build + native tests + ELF checks + tarball
#   QUICK=1 bash scripts/build_linux_utm.sh    # Fast incremental build (skips native tests)
#   USE_WORKTREE=1 bash scripts/build_linux_utm.sh  # Stream current working tree instead of HEAD

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
OTIS_ROOT="/Volumes/OTIS/Claude Outputs/Reapertips/RT Amp"
OUTPUT_DIR="${RT_AMP_OUTPUT_DIR:-$OTIS_ROOT}"

VM_NAME="${LINUX_VM_NAME:-Linux REAPER}"
SSH_HOST="${LINUX_SSH_HOST:-127.0.0.1}"
SSH_PORT="${LINUX_SSH_PORT:-2222}"
SSH_USER="${LINUX_SSH_USER:-ubuntu}"
QUICK="${QUICK:-0}"
USE_WORKTREE="${USE_WORKTREE:-0}"

VERSION="$(python3 -c '
import re, sys
txt = open(sys.argv[1]).read()
m = re.search(r"project\s*\(\s*RT_Amp\s+VERSION\s+([0-9]+\.[0-9]+\.[0-9]+)", txt)
assert m, "Version not found"
print(m.group(1))
' "$REPO_ROOT/CMakeLists.txt")"

PKG_NAME="NamStage-Linux-v${VERSION}-x86_64"
TARBALL_NAME="${PKG_NAME}.tar.gz"
SSH_KEY="${LINUX_SSH_KEY:-/Volumes/OTIS/Claude Outputs/reascripts-linux/id_vm}"
SSH_KEY_OPTS=()
if [ -f "$SSH_KEY" ]; then
  SSH_KEY_OPTS=(-i "$SSH_KEY" -o IdentitiesOnly=yes)
fi
SSH_CMD=(ssh -p "$SSH_PORT" "${SSH_KEY_OPTS[@]}" -o BatchMode=yes -o ConnectTimeout=5 "${SSH_USER}@${SSH_HOST}")

echo "=== [Linux 1/4] Checking UTM VM '${VM_NAME}' and SSH (${SSH_USER}@${SSH_HOST}:${SSH_PORT}) ==="
if [ -x "/Applications/UTM.app/Contents/MacOS/utmctl" ]; then
  VM_STATUS="$("/Applications/UTM.app/Contents/MacOS/utmctl" status "$VM_NAME" 2>/dev/null || echo "unknown")"
  echo "  VM status: ${VM_STATUS}"
  if [ "$VM_STATUS" != "started" ]; then
    echo "ERROR: UTM VM '${VM_NAME}' is not started (status: ${VM_STATUS}). Start it in UTM and retry." >&2
    exit 1
  fi
fi
"${SSH_CMD[@]}" 'echo "  SSH connected: $(whoami)@$(hostname) ($(uname -m))"'

echo "=== [Linux 2/4] Syncing NamStage v${VERSION} source to ~/namstage/src ==="
if [ "$USE_WORKTREE" = "1" ]; then
  tar -C "$REPO_ROOT" \
    --exclude='.git' \
    --exclude='build' \
    --exclude='dist' \
    --exclude='.wrangler' \
    --exclude='website' \
    --exclude='_claude' \
    -cf - . | "${SSH_CMD[@]}" '
      set -euo pipefail
      rm -rf ~/namstage/src_new
      mkdir -p ~/namstage/src_new
      tar -xf - -C ~/namstage/src_new
      rm -rf ~/namstage/src
      mv ~/namstage/src_new ~/namstage/src
    '
else
  git -C "$REPO_ROOT" archive --format=tar HEAD | "${SSH_CMD[@]}" '
    set -euo pipefail
    rm -rf ~/namstage/src_new
    mkdir -p ~/namstage/src_new
    tar -xf - -C ~/namstage/src_new
    rm -rf ~/namstage/src
    mv ~/namstage/src_new ~/namstage/src
  '
fi

echo "=== [Linux 3/4] Building x86_64 Release (QUICK=${QUICK}) ==="
"${SSH_CMD[@]}" "QUICK='${QUICK}' VERSION='${VERSION}' PKG_NAME='${PKG_NAME}' bash -s" <<'REMOTE_EOF'
set -euo pipefail
export TIPRIG_TONE3000_CLIENT_ID_FILE="$HOME/namstage/.t3k_key"

BUILD_TARGETS=(tiprig_standalone namstage_vst3_scanner rt_amp_clap rt_amp_vst3)
if [ "$QUICK" != "1" ]; then
  BUILD_TARGETS+=(rt_amp_dep_smoke rt_amp_dsp_tests rt_amp_looper_tests)
fi

cmake --build "$HOME/namstage/build-x86_64" --target "${BUILD_TARGETS[@]}" -j "${LINUX_JOBS:-2}"

if grep -q 'RT_AMP_TONE3000_CLIENT_ID ""' "$HOME/namstage/build-x86_64/generated/tone3000_config.h"; then
  echo "ERROR: RT_AMP_TONE3000_CLIENT_ID is empty in build-x86_64/generated/tone3000_config.h" >&2
  exit 1
fi
echo "OK: live TONE3000 key configured (x86_64)"

# Verify ELF exports & version string (avoid -q so pipefail doesn't hit SIGPIPE 141)
x86_64-linux-gnu-nm -D "$HOME/namstage/build-x86_64/artifacts/NamStage.clap" | grep ' clap_entry$' >/dev/null
x86_64-linux-gnu-nm -D "$HOME/namstage/build-x86_64/artifacts/NamStage.vst3/Contents/x86_64-linux/NamStage.so" | grep ' GetPluginFactory$' >/dev/null
strings "$HOME/namstage/build-x86_64/artifacts/NamStage" | grep -x "$VERSION" >/dev/null
echo "OK: x86_64 ELF exports (clap_entry, GetPluginFactory) & version ${VERSION}"

if [ "$QUICK" != "1" ]; then
  echo "--- Building & running native arm64 headless tests ---"
  cmake --build "$HOME/namstage/build-arm64" --target rt_amp_dep_smoke rt_amp_dsp_tests rt_amp_looper_tests -j "${LINUX_JOBS:-2}"
  TMP_HOME="$(mktemp -d)"
  trap 'rm -rf "$TMP_HOME"' EXIT
  HOME="$TMP_HOME" "$HOME/namstage/build-arm64/rt_amp_dep_smoke"
  HOME="$TMP_HOME" "$HOME/namstage/build-arm64/rt_amp_dsp_tests" | tail -n 10
  HOME="$TMP_HOME" "$HOME/namstage/build-arm64/rt_amp_looper_tests"
fi

# Package tarball using install.sh/README.txt template from existing pkg or generated fallback
PKG_DIR="$HOME/namstage/pkg/$PKG_NAME"
rm -rf "$PKG_DIR"
mkdir -p "$PKG_DIR"
cp -a "$HOME/namstage/build-x86_64/artifacts/NamStage" "$PKG_DIR/"
cp -a "$HOME/namstage/build-x86_64/artifacts/NamStage.clap" "$PKG_DIR/"
cp -a "$HOME/namstage/build-x86_64/artifacts/NamStage.vst3" "$PKG_DIR/"
cp -a "$HOME/namstage/build-x86_64/artifacts/namstage_vst3_scanner" "$PKG_DIR/"
cp "$HOME/namstage/src/LICENSE" "$PKG_DIR/"
cp "$HOME/namstage/src/THIRD_PARTY_NOTICES.md" "$PKG_DIR/"
if [ -f "$HOME/namstage/src/installer/linux/namstage.desktop" ]; then
  cp "$HOME/namstage/src/installer/linux/namstage.desktop" "$PKG_DIR/namstage.desktop"
fi

TEMPLATE_DIR="$(find "$HOME/namstage/pkg" -maxdepth 2 -type f -name 'install.sh' -printf '%h\n' | sort | tail -n 1 || true)"
if [ -n "$TEMPLATE_DIR" ] && [ -f "$TEMPLATE_DIR/install.sh" ]; then
  cp "$TEMPLATE_DIR/install.sh" "$PKG_DIR/install.sh"
  chmod 755 "$PKG_DIR/install.sh"
  sed -E "s/v[0-9]+\.[0-9]+\.[0-9]+/v${VERSION}/g" "$TEMPLATE_DIR/README.txt" > "$PKG_DIR/README.txt"
else
  echo "ERROR: Missing install.sh template in ~/namstage/pkg/" >&2
  exit 1
fi

tar -C "$HOME/namstage/pkg" -czf "$HOME/namstage/${PKG_NAME}.tar.gz" "$PKG_NAME"
ls -lh "$HOME/namstage/${PKG_NAME}.tar.gz"
REMOTE_EOF

echo "=== [Linux 4/4] Pulling ${TARBALL_NAME} to ${OUTPUT_DIR} ==="
mkdir -p "$OUTPUT_DIR"
scp -P "$SSH_PORT" "${SSH_KEY_OPTS[@]}" "${SSH_USER}@${SSH_HOST}:~/namstage/${TARBALL_NAME}" "$OUTPUT_DIR/${TARBALL_NAME}"
ls -lh "$OUTPUT_DIR/${TARBALL_NAME}"
shasum -a 256 "$OUTPUT_DIR/${TARBALL_NAME}"
echo "Linux x86_64 build complete: $OUTPUT_DIR/${TARBALL_NAME}"
