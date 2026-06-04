#!/usr/bin/env bash
# Play an autopilot snapshot BY HAND in the terminal (no autopilot).
# A load consumes the save (.cs is deleted on load), so we copy the master
# snapshot into a throwaway play dir each time -- replay as often as you like.
#
# Usage: ./play_snapshot.sh [snapshot_name]
#   snapshot_name = a directory under .snapshots/ (default: newest snap_* dir).
#   The game -name is derived from the .cs file inside <snapshot>/saves/.
#
# Snapshots are produced in-game by the debug-harness snapshot key (Ctrl-T),
# which writes .snapshots/snap_<place>_t<turn>/saves/<name>.cs. Older hand-made
# snapshots (e.g. s6_D-5_fight) still work -- just pass their dir name.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
SRC="$HERE/../../crawl-ref/source"
SNAP_ROOT="$HERE/.snapshots"

NAME="${1:-}"
if [ -z "$NAME" ]; then
  # newest snapshot directory
  NAME="$(ls -1dt "$SNAP_ROOT"/*/ 2>/dev/null | head -1 | xargs -r basename)"
  [ -n "$NAME" ] || { echo "no snapshots under $SNAP_ROOT"; exit 1; }
fi
SNAP="$SNAP_ROOT/$NAME"
[ -d "$SNAP/saves" ] || { echo "no snapshot at $SNAP (expected $SNAP/saves/)"; exit 1; }

# Derive the game -name from the single .cs package in the snapshot.
CS="$(ls -1 "$SNAP"/saves/*.cs 2>/dev/null | head -1)"
[ -n "$CS" ] || { echo "no .cs save file in $SNAP/saves/"; exit 1; }
GAME_NAME="$(basename "$CS" .cs)"

PLAY="$(mktemp -d /tmp/ap-play-XXXXXX)"
cp -r --preserve=links "$SNAP/saves" "$PLAY/saves"
for sub in db des; do
  [ -e "$PLAY/saves/$sub" ] || ln -s "$SRC/saves/$sub" "$PLAY/saves/$sub"
done
echo "Playing snapshot '$NAME' as -name $GAME_NAME  (throwaway copy: $PLAY)"
echo "NO -autopilot: you drive. (Ctrl-V steps the autopilot one decision if you want to watch it.)"
exec "$SRC/crawl" -name "$GAME_NAME" -dir "$PLAY/"
