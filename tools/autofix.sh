#!/usr/bin/env bash
# One command after a crash: update the repo, read the crash target from
# the app logs, lift the missing function and rebuild the app libs.
#
#   bash tools/autofix.sh
#   bash tools/autofix.sh --all   # once: lift every switch case up front
#
# Only fixes "unresolved dispatch" crashes (a function missing from the
# lib). Anything else needs the logs looked at.
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
# git pull may replace this file while bash is reading it, so update
# first and then restart from the new copy.
if [ "${AUTOFIX_PULLED:-0}" != 1 ] && [ "${NO_PULL:-0}" != 1 ]; then
  git -C "$ROOT" pull --ff-only -q ||
    echo "autofix: git pull failed, continuing with the current code"
  AUTOFIX_PULLED=1 exec bash "$ROOT/tools/autofix.sh" "$@"
fi
OUT="${LIFT_OUT:-$HOME/dmc5-lift-local}"
DEST="${APP_OUT:-/sdcard/Download/dmc5-app}"
BUILD_LOG="$DEST/autofix.log"
mkdir -p "$OUT" "$DEST"

targets=$(cat "$DEST/run.log" "$DEST/run.log.prev" 2>/dev/null |
  grep -aoE 'unresolved dispatch(_jmp)? target=0x[0-9a-fA-F]+' |
  grep -oE '0x[0-9a-fA-F]+$' | sort -u)
if [ -n "$targets" ]; then
  echo "autofix: crash target(s) in the app log:" $targets
else
  echo "autofix: no missing-function crash in $DEST/run.log(.prev)"
  echo "autofix: if the app did crash, open it once (do not press START),"
  echo "autofix: wait 10 seconds and run this again. Still nothing: the crash"
  echo "autofix: is another kind, send run.log, run.log.prev and crash.log."
fi

if [ "${1:-}" = --all ]; then
  EXE="${EXE:-${GAME_DIR:-/sdcard/Download/Maglev/DevilMayCry5}/DevilMayCry5.exe}"
  [ -f "$EXE" ] || { echo "autofix: exe not found: $EXE (set EXE=)"; exit 1; }
  echo "autofix: lifting all switch cases (long; keep the phone on charge)"
  if ! SPLIT_SWITCHES=1 WORKERS="${WORKERS:-2}" \
       bash "$ROOT/tools/supplement_lift.sh" "$EXE" 2>&1 |
       tee "$DEST/autofix-all.log"
  then
    echo "autofix: FAILED, send $DEST/autofix-all.log"
    exit 1
  fi
fi

echo "autofix: building (log: $BUILD_LOG)"
if WORKERS="${WORKERS:-4}" bash "$ROOT/tools/build_app_lib.sh" 2>&1 | tee "$BUILD_LOG"
then
  echo
  echo "autofix: BUILD OK"
  echo "autofix: now open the app, pick both .so from $DEST, Load libs, START"
else
  echo
  echo "autofix: BUILD FAILED, send $BUILD_LOG"
  exit 1
fi
