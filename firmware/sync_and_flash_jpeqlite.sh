#!/bin/sh
# sync_and_flash_jpeqlite.sh -- sync JPEQLITE sketch VM -> Surface Go 2,
# verify by md5, compile in a FRESH explicit build dir, string-check the
# binary, and (only with --flash PORT) upload FROM THAT SAME build dir.
#
# Why this exists (2026-12-17 09:49 regression):
#   `arduino-cli upload <sketch> -p PORT -b FQBN` WITHOUT --build-path
#   does NOT compile ("This does NOT compile the sketch prior to upload",
#   arduino-cli 1.6.0 upload --help). It silently uploads whatever binary
#   is in the default sketch cache
#   (~/.cache/arduino/sketches/<hash>/JPEQLITE.ino.bin), which on
#   2026-12-17 was the 2026-12-16 22:00 build (2,080,768 B, "[MARINE]"),
#   even though the synced source and the explicit build-settings dir
#   (2,104,432 B, "[MW]") were correct. Bare `upload` is therefore banned:
#   upload always takes --build-path pointing at the dir just compiled
#   and string-checked by this script.
#
# Usage:
#   sync_and_flash_jpeqlite.sh --verify-only
#       md5-compare local sketch vs Surface sketch, change nothing.
#   sync_and_flash_jpeqlite.sh --check-bin SURFACE_BIN_PATH
#       Run the pre-flash string gate on an existing Surface binary.
#   sync_and_flash_jpeqlite.sh
#       Regenerate vendor/, rsync to Surface, md5-verify, compile in
#       build-<timestamp>, string-check. No upload.
#   sync_and_flash_jpeqlite.sh --flash /dev/ttyACM0
#       As above, then upload with --build-path <that dir>.
#
# Secrets (wifi_config.h, send_config.h) live only on the Surface and are
# never synced or deleted. build*/ *.bak-* *.log on the Surface are kept.
set -eu

FW_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
SKETCH="$FW_DIR/JPEQLITE"
SURFACE="yngmt@<tailscale-address>"
REMOTE_DIR="Documents/Arduino/JPEQLITE"
FQBN="esp32:esp32:XIAO_ESP32S3:PSRAM=opi"
ssh_surface() {
  ssh -i $HOME/.ssh/id_ed25519 -o IdentitiesOnly=yes \
    -o UserKnownHostsFile=$HOME/.ssh/known_hosts \
    -o ProxyCommand="python3 $HOME/workspace/tools/proxy_connect.py %h %p" "$@"
}
RSYNC_SSH="ssh -i $HOME/.ssh/id_ed25519 -o IdentitiesOnly=yes -o UserKnownHostsFile=$HOME/.ssh/known_hosts -o ProxyCommand='python3 $HOME/workspace/tools/proxy_connect.py %h %p'"

# Files that make up the sketch (same set both sides).
manifest_local() {
  (cd "$SKETCH" && find . -type f \
     ! -path './build*/*' ! -name '*.log' ! -name '*.bak-*' \
     ! -name 'wifi_config.h' ! -name 'send_config.h' \
     -print0 | sort -z | xargs -0 md5sum | LC_ALL=C sort -k2)
}
manifest_remote() {
  ssh_surface "$SURFACE" "cd ~/$REMOTE_DIR && find . -type f \
     ! -path './build*/*' ! -name '*.log' ! -name '*.bak-*' \
     ! -name 'wifi_config.h' ! -name 'send_config.h' \
     -print0 | sort -z | xargs -0 md5sum | LC_ALL=C sort -k2"
}
verify_md5() {
  L=$(manifest_local); R=$(manifest_remote)
  if [ "$L" = "$R" ]; then
    echo "MD5 OK: $(printf '%s\n' "$L" | wc -l) files identical local <-> Surface"
  else
    echo "MD5 MISMATCH (local vs Surface):" >&2
    printf '%s\n' "$L" > /tmp/jpeqlite-manifest-local.txt
    printf '%s\n' "$R" > /tmp/jpeqlite-manifest-surface.txt
    diff /tmp/jpeqlite-manifest-local.txt /tmp/jpeqlite-manifest-surface.txt >&2 || true
    exit 1
  fi
}
# Pre-flash gate: the exact regression strings. Extend as formats change.
check_bin() {
  bin=$1
  echo "check-bin: $bin"
  ssh_surface "$SURFACE" "ls -l --time-style=full-iso $bin; md5sum $bin; \
    echo -n '[MW] count: '; strings $bin | grep -c '^\[MW\] ' || true; \
    echo -n '[MARINE] count: '; strings $bin | grep -c '^\[MARINE\] ' || true" \
    > /tmp/jpeqlite-check-bin.txt
  cat /tmp/jpeqlite-check-bin.txt
  grep -q '^\[MW\] count: [1-9]' /tmp/jpeqlite-check-bin.txt || {
    echo "REJECT: no [MW] string in binary -- stale or wrong build, not flashing" >&2; exit 1; }
  grep -q '^\[MARINE\] count: 0' /tmp/jpeqlite-check-bin.txt || {
    echo "REJECT: [MARINE] string present -- pre-2026-12-17 format, not flashing" >&2; exit 1; }
  echo "STRING GATE OK"
}

MODE=build; PORT=""
case "${1:-}" in
  --verify-only) MODE=verify ;;
  --check-bin)   MODE=check; BIN=${2:?--check-bin needs a Surface path} ;;
  --flash)       MODE=flash; PORT=${2:?--flash needs a port} ;;
  "")            ;;
  *) echo "unknown arg: $1" >&2; exit 2 ;;
esac

if [ "$MODE" = verify ]; then verify_md5; exit 0; fi
if [ "$MODE" = check ]; then check_bin "$BIN"; exit 0; fi

# 1. Vendor modules are generated; regenerate so core/net/ota changes
#    cannot be left behind in src/vendor/.
"$FW_DIR/sync_modules.sh" >/dev/null
echo "vendor regenerated via sync_modules.sh"

# 2. Sync whole sketch (not hand-picked files). --delete removes files
#    deleted locally; excludes protect Surface-only secrets/build dirs.
rsync -az --delete -e "$RSYNC_SSH" \
  --exclude 'build*/' --exclude '*.log' --exclude '*.bak-*' \
  --exclude 'wifi_config.h' --exclude 'send_config.h' \
  "$SKETCH/" "$SURFACE:$REMOTE_DIR/"
echo "rsync done"

# 3. Prove the trees match before compiling anything.
verify_md5

# 4. Compile in a fresh, explicit, timestamped build dir.
BUILD="build-$(date +%Y%m%d-%H%M%S)"
echo "compiling on Surface: --build-path $BUILD"
ssh_surface "$SURFACE" "~/.local/bin/arduino-cli compile -b '$FQBN' \
  --build-path ~/$REMOTE_DIR/$BUILD ~/$REMOTE_DIR"

# 5. String-check the binary that would be flashed.
check_bin "~/$REMOTE_DIR/$BUILD/JPEQLITE.ino.bin"

# 6. Upload ONLY from that checked dir. Never bare `arduino-cli upload`.
if [ "$MODE" = flash ]; then
  echo "uploading $BUILD to $PORT (explicit --build-path)"
  ssh_surface "$SURFACE" "~/.local/bin/arduino-cli upload -p '$PORT' -b '$FQBN' \
    --build-path ~/$REMOTE_DIR/$BUILD ~/$REMOTE_DIR"
else
  echo "no upload (pass --flash PORT to upload $BUILD)"
fi
