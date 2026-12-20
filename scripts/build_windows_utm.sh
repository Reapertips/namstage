#!/usr/bin/env bash
set -euo pipefail

# Orchestrates local Windows x64 builds inside the "Windows REAPER" UTM VM via utmctl.
# Zero GitHub Actions minutes required.
#
# Usage:
#   bash scripts/build_windows_utm.sh --setup   # One-time VM toolchain install (VS Build Tools, CMake, Git, Inno Setup)
#   bash scripts/build_windows_utm.sh           # Incremental build + tests + Inno Setup installer
#   QUICK=1 bash scripts/build_windows_utm.sh   # Fast incremental build (skips unit tests & clap-validator)
#   CLEAN=1 bash scripts/build_windows_utm.sh   # Clean CMake build directory inside VM

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
UTMCTL="${UTMCTL:-/Applications/UTM.app/Contents/MacOS/utmctl}"
VM_NAME="${UTM_VM_NAME:-Windows REAPER}"

OTIS_ROOT="/Volumes/OTIS/Claude Outputs/Reapertips/RT Amp"
if [ -n "${RT_AMP_OUTPUT_DIR:-}" ]; then
  OUTPUT_DIR="$RT_AMP_OUTPUT_DIR"
elif [ -d "$OTIS_ROOT" ]; then
  OUTPUT_DIR="$OTIS_ROOT"
else
  OUTPUT_DIR="$REPO_ROOT/dist/windows"
fi

STAGE_DIR="$OUTPUT_DIR/.utm_win_stage"
mkdir -p "$OUTPUT_DIR" "$STAGE_DIR"

MODE="build"
for arg in "$@"; do
  case "$arg" in
    --setup) MODE="setup" ;;
    --quick) QUICK=1 ;;
    --clean) CLEAN=1 ;;
    *)
      echo "Unknown argument: $arg" >&2
      echo "Usage: $0 [--setup] [--quick] [--clean]" >&2
      exit 1
      ;;
  esac
done

if [ ! -x "$UTMCTL" ]; then
  echo "ERROR: utmctl not found at $UTMCTL" >&2
  exit 1
fi

VM_STATE="$("$UTMCTL" status "$VM_NAME" 2>/dev/null || true)"
if [[ "$VM_STATE" != *"started"* ]]; then
  echo "ERROR: UTM VM '$VM_NAME' is not running (status: '${VM_STATE:-unknown}')." >&2
  echo "Open UTM and start '$VM_NAME', then re-run this script." >&2
  exit 1
fi

wait_for_vm_file() {
  local vm_done_file="$1"
  local label="$2"
  local poll_secs="${3:-5}"
  local expected_id="${4:-}"
  local local_probe="$STAGE_DIR/done_probe.txt"
  local elapsed=0

  echo "Waiting for VM task ($label) to finish..."
  while true; do
    if "$UTMCTL" file pull "$VM_NAME" "$vm_done_file" > "$local_probe" 2>/dev/null && [ -s "$local_probe" ]; then
      local got_id
      got_id="$(LC_ALL=C sed '1s/^\xef\xbb\xbf//' "$local_probe" | tr -d '\r\n')"
      if [ -z "$expected_id" ] || [ "$got_id" = "$expected_id" ]; then
        echo "VM task ($label) finished after ~${elapsed}s."
        return 0
      fi
    fi
    sleep "$poll_secs"
    elapsed=$((elapsed + poll_secs))
    if (( elapsed % 30 == 0 )); then
      echo "  ...still running (${elapsed}s elapsed)"
    fi
  done
}

cleanup_stage() {
  if [ -d "$STAGE_DIR" ]; then
    if command -v trash >/dev/null 2>&1; then
      trash "$STAGE_DIR" >/dev/null 2>&1 || true
    fi
  fi
}
trap cleanup_stage EXIT

run_vm_setup() {
  echo "=== [UTM Setup] Pushing setup_windows_vm.ps1 to '$VM_NAME' ==="
  "$UTMCTL" file push "$VM_NAME" 'C:\Windows\Temp\setup_windows_vm.ps1' < "$SCRIPT_DIR/setup_windows_vm.ps1"

  local setup_run_id="setup_$(date +%s)_$$"
  echo "=== [UTM Setup] Running toolchain install inside VM (may take 5-15 min on first run) ==="
  "$UTMCTL" exec "$VM_NAME" --cmd 'C:\Windows\System32\WindowsPowerShell\v1.0\powershell.exe' \
    -NoProfile -ExecutionPolicy Bypass -File 'C:\Windows\Temp\setup_windows_vm.ps1' -RunId "$setup_run_id" || true

  wait_for_vm_file 'C:\Windows\Temp\namstage_vm_setup.done' "VM Setup" 10 "$setup_run_id"

  "$UTMCTL" file pull "$VM_NAME" 'C:\Windows\Temp\namstage_vm_setup.log' > "$STAGE_DIR/setup.log" || true
  "$UTMCTL" file pull "$VM_NAME" 'C:\Windows\Temp\namstage_vm_setup_status.txt' > "$STAGE_DIR/setup_status.txt" || true

  echo "--- VM Setup Log ---"
  cat "$STAGE_DIR/setup.log" || true
  echo "--------------------"

  local setup_status
  setup_status="$(LC_ALL=C sed '1s/^\xef\xbb\xbf//' "$STAGE_DIR/setup_status.txt" 2>/dev/null | tr -d '\r\n' || echo 'UNKNOWN')"
  if [ "$setup_status" != "OK" ]; then
    echo "ERROR: VM setup failed ($setup_status)" >&2
    exit 1
  fi
  echo "VM '$VM_NAME' is ready for local Windows x64 builds."
}

if [ "$MODE" = "setup" ]; then
  run_vm_setup
  exit 0
fi

# Build mode
echo "=== [1/4] Packing clean source tree for VM ==="
SRC_TAR="$STAGE_DIR/namstage_src.tar.gz"
COPYFILE_DISABLE=1 tar -czf "$SRC_TAR" \
  -C "$REPO_ROOT" \
  --exclude='.git' \
  --exclude='.agent' \
  --exclude='AGENTS.md' \
  --exclude='CLAUDE.md' \
  --exclude='STATUS.md' \
  --exclude='docs/screenshots' \
  --exclude='build' \
  --exclude='dist' \
  --exclude='_claude' \
  --exclude='__pycache__' \
  --exclude='website' \
  --exclude='.wrangler' \
  --exclude='presets/Preset batch 1' \
  --exclude='.DS_Store' \
  --exclude='*.dmg' \
  --exclude='*.pkg' \
  --exclude='*.zip' \
  --exclude='*.exe' \
  .

echo "=== [2/4] Pushing source & build script to '$VM_NAME' ==="
"$UTMCTL" file push "$VM_NAME" 'C:\Windows\Temp\namstage_src_1012.tar.gz' < "$SRC_TAR"
"$UTMCTL" file push "$VM_NAME" 'C:\Windows\Temp\build_windows_local.ps1' < "$SCRIPT_DIR/build_windows_local.ps1"

# Resolve TONE3000 publishable key (env var -> local KEYS file) so Windows builds never silently ship mock-only
T3K_KEY="${TIPRIG_TONE3000_CLIENT_ID:-}"
if [ -z "$T3K_KEY" ]; then
  DEFAULT_KEY_FILE="$REPO_ROOT/../../_Claude/KEYS/tone3000_client_id.txt"
  if [ -n "${TIPRIG_TONE3000_CLIENT_ID_FILE:-}" ] && [ -f "$TIPRIG_TONE3000_CLIENT_ID_FILE" ]; then
    T3K_KEY="$(tr -d '\r\n' < "$TIPRIG_TONE3000_CLIENT_ID_FILE")"
  elif [ -f "$DEFAULT_KEY_FILE" ]; then
    T3K_KEY="$(tr -d '\r\n' < "$DEFAULT_KEY_FILE")"
  fi
fi
if [ -z "$T3K_KEY" ] && [ "${RT_AMP_ALLOW_NO_T3K_KEY:-0}" != "1" ]; then
  echo "ERROR: TIPRIG_TONE3000_CLIENT_ID is not set and KEYS/tone3000_client_id.txt was not found." >&2
  echo "Set TIPRIG_TONE3000_CLIENT_ID (or RT_AMP_ALLOW_NO_T3K_KEY=1 to allow a mock-only build)." >&2
  exit 1
fi

PS_ARGS=(
  -NoProfile -ExecutionPolicy Bypass
  -File 'C:\Windows\Temp\build_windows_local.ps1'
)
if [ -n "$T3K_KEY" ]; then
  PS_ARGS+=(-Tone3000ClientId "$T3K_KEY")
fi
if [ "${QUICK:-0}" = "1" ]; then
  PS_ARGS+=(-SkipTests)
fi
if [ "${CLEAN:-0}" = "1" ]; then
  PS_ARGS+=(-CleanBuild)
fi

run_vm_build() {
  local build_run_id="build_$(date +%s)_$$"
  echo "=== [3/4] Running Windows x64 Release build inside '$VM_NAME' ==="
  "$UTMCTL" exec "$VM_NAME" --cmd 'C:\Windows\System32\WindowsPowerShell\v1.0\powershell.exe' "${PS_ARGS[@]}" -RunId "$build_run_id" || true

  wait_for_vm_file 'C:\Windows\Temp\namstage_win_build.done' "Windows x64 Build" 5 "$build_run_id"

  "$UTMCTL" file pull "$VM_NAME" 'C:\Windows\Temp\namstage_win_build.log' > "$STAGE_DIR/build.log" || true
  "$UTMCTL" file pull "$VM_NAME" 'C:\Windows\Temp\namstage_win_build_status.txt' > "$STAGE_DIR/build_status.txt" || true

  echo "--- VM Build Log ---"
  cat "$STAGE_DIR/build.log" || true
  echo "--------------------"

  STATUS="$(LC_ALL=C sed '1s/^\xef\xbb\xbf//' "$STAGE_DIR/build_status.txt" 2>/dev/null | tr -d '\r\n' || echo 'UNKNOWN')"
}

run_vm_build

if [ "$STATUS" = "MISSING_TOOLCHAIN" ] && [ "${AUTO_SETUP:-1}" = "1" ]; then
  echo "=== Toolchain missing in '$VM_NAME' — running one-time auto-setup and retrying build ==="
  run_vm_setup
  run_vm_build
fi

if [ "$STATUS" != "OK" ]; then
  echo "ERROR: Windows build failed ($STATUS)" >&2
  exit 1
fi

echo "=== [4/4] Pulling Windows installer & portable zip to $OUTPUT_DIR ==="
"$UTMCTL" file pull "$VM_NAME" 'C:\Windows\Temp\namstage_win_meta.txt' > "$STAGE_DIR/meta.txt"
VERSION="$(LC_ALL=C sed '1s/^\xef\xbb\xbf//' "$STAGE_DIR/meta.txt" | grep '^VERSION=' | cut -d= -f2 | tr -d '\r\n')"

FINAL_EXE="$OUTPUT_DIR/NamStage-Setup-${VERSION}-x64.exe"
FINAL_ZIP="$OUTPUT_DIR/NamStage-Windows-v${VERSION}.zip"

for TARGET in "$FINAL_EXE" "$FINAL_ZIP"; do
  if [ -e "$TARGET" ] && command -v trash >/dev/null 2>&1; then
    trash "$TARGET"
  fi
done

"$UTMCTL" file pull "$VM_NAME" 'C:\Windows\Temp\namstage_win_installer.exe' > "$FINAL_EXE"
"$UTMCTL" file pull "$VM_NAME" 'C:\Windows\Temp\namstage_win_portable.zip' > "$FINAL_ZIP"

echo ""
echo "Windows x64 local UTM build ready:"
ls -lh "$FINAL_EXE" "$FINAL_ZIP"
shasum -a 256 "$FINAL_EXE" "$FINAL_ZIP"
