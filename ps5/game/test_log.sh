#!/bin/bash
# nfshp2_log.c on the PC, in a folder of its own with small files and stand-ins for the games: prints what went wrong, or "all ok"
set -u
here=$(cd "$(dirname "$0")" && pwd); T=$(mktemp -d "${TMPDIR:-/tmp}/nfshp2_log_test.XXXXXX"); export NFSHP2_TEST_ROOT=$T
cc -O2 -Wall -Wextra -Wno-format-truncation -o "$T/log" "$here/nfshp2_log.c" || exit 1
S=$T/mnt/usb0/nfshp2; D=$T/data/nfshp2; bad=0
ok() { if eval "$2"; then echo "  ok   $1"; else echo "  BAD  $1"; bad=1; fi; }
start() { "$T/log" > "$T/out.txt" 2>&1 & P=$!; disown; sleep "${1:-2}"; }
stop() { touch "$S/stop.txt"; timeout 8 tail --pid=$P -f /dev/null; rm -f "$S/stop.txt"; }
seen() { grep -q "on screen.*$1" "$T/out.txt"; }
manifest() { python3 "$here/make_manifest.py" "$S/data" > /dev/null; }
mkdir -p "$S/data/a b/c" "$T/data"
head -c 5000000 /dev/urandom > "$S/data/a b/c/big.bin"; echo one > "$S/data/one.txt"; echo two > "$S/data/two.txt"; : > "$S/data/empty"; echo NFS_FIT=1 > "$S/data/launch.ini"
start; ok "no manifest: says so" 'seen "NOT ON THE USB DRIVE"'; stop
manifest; start; ok "first copy" 'diff -r -x ".manifest*" "$S/data" "$D/data"'; ok "told: copying, complete" 'seen "copying the game files, 4 files" && seen "copy complete"'
"$T/log" > "$T/second.txt" 2>&1; ok "a second one leaves" 'grep -q "running already" "$T/second.txt"'; stop
start; ok "nothing new" 'seen "up to date"'; stop
echo changed > "$S/data/one.txt"; touch -d "+10 seconds" "$S/data/one.txt"; rm "$S/data/two.txt"; echo new > "$S/data/new.txt"; echo mine > "$D/data/not_ours.txt"; rm "$S/data/launch.ini"; manifest
start; ok "an update: 2 files" 'seen "updated game files, 2 files"'; ok "changed, new, removed" '[ "$(cat "$D/data/one.txt")" = changed ] && [ -f "$D/data/new.txt" ] && [ ! -e "$D/data/two.txt" ]'
ok "a file it did not copy stays" '[ -f "$D/data/not_ours.txt" ]'; ok "launch.ini gone as on the stick" '[ ! -e "$D/data/launch.ini" ]'; stop
echo damaged! > "$S/data/one.txt"; sed -i 's/^.* one.txt/9 00000001 one.txt/' "$S/data/manifest.txt"
start; ok "a bad sum: told, no manifest there" 'seen "COPY FAILED" && [ ! -e "$D/data/manifest.txt" ]'; stop
rm "$S/data/.manifest_cache.json"; manifest; sed -i '$d' "$S/data/manifest.txt"; start; ok "a manifest cut short is not trusted" 'seen "no game files\|NOT ON THE USB"'; stop
manifest; start; ok "whole again" '[ "$(cat "$D/data/one.txt")" = damaged! ] && [ -f "$D/data/manifest.txt" ]'
for t in "" _day _night _audit; do
    L=$T/data/nfshp2$t/logs; mkdir -p "$L" "$T/data/nfshp2$t/telemetry"; echo old > "$T/data/nfshp2$t/telemetry/old_run.log"; touch -d "-1 hour" "$T/data/nfshp2$t/telemetry/old_run.log"
    mkdir -p "$S/logs$t"; echo before > "$S/logs$t/ps5_log.txt"
    sleep 100 & G=$!; disown; echo "log$t" > "$L/ps5_log.txt"; echo tele > "$T/data/nfshp2$t/telemetry/position.log"; echo $G > "$L/pid.txt"; sleep 2
    ok "title '$t' runs: nothing on the stick yet" '[ "$(cat "$S/logs$t/ps5_log.txt")" = before ]'
    echo more >> "$L/ps5_log.txt"; kill -9 $G; sleep 4
    ok "title '$t' closed: its logs copied, the run before in prev" 'grep -q more "$S/logs$t/ps5_log.txt" && [ -f "$S/logs$t/position.log" ] && [ ! -e "$S/logs$t/old_run.log" ] && [ "$(cat "$S/logs$t/prev/ps5_log.txt")" = before ] && [ -f "$S/logs$t/end.txt" ]'
done
ok "told by name" 'seen "NFSHP2 Night closed, copying its logs" && seen "NFSHP2 Audit: log copy complete" && seen "NFSHP2 Day: log copy"'
n=$(grep -c "log copy complete" "$T/out.txt"); sleep 3; ok "each once" '[ "$(grep -c "log copy complete" "$T/out.txt")" = "$n" ] && [ "$n" = 4 ]'; stop
echo 999999 > "$D/logs/pid.txt"; echo frozen > "$D/logs/ps5_log.txt"; start; ok "a run left behind is copied at the start" 'grep -q frozen "$S/logs/ps5_log.txt" && grep -q "not watching" "$S/logs/end.txt"'; stop
echo 999998 > "$D/logs/pid.txt"; mv "$T/mnt" "$T/gone"; start; ok "no stick: told, nothing lost" 'seen "USB drive is not there" && [ -f "$D/data/one.txt" ] && [ -f "$D/logs/ps5_log.txt" ]'; sleep 3
ok "told once" '[ "$(grep -c "USB drive is not there" "$T/out.txt")" = 1 ]'; echo late >> "$D/logs/ps5_log.txt"; mv "$T/gone" "$T/mnt"; sleep 4; ok "the stick back: copied" 'grep -q late "$S/logs/ps5_log.txt" && [ "$(grep -c "log copy complete" "$T/out.txt")" = 1 ]'; stop
pgrep -f "^$T/log" > /dev/null && { echo "  BAD  one still runs"; bad=1; }
[ $bad = 0 ] && { echo "all ok"; find "$T" -delete; } || { echo "SOMETHING IS WRONG, kept: $T"; tail -30 "$T/out.txt"; exit 1; }
