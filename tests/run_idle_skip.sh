#!/bin/sh
# Skipping the SH-2 idle loops leaves the same machine state, video and audio as running them.
#   run_idle_skip.sh <stv_headless> <core.so> <system dir> <new output dir> <frames> <rom.zip>...
set -u
[ $# -ge 6 ] || { sed -n 2,3p "$0"; exit 2; }
headless=$1; core=$2; sys=$3; out=$4; frames=$5; shift 5
mkdir "$out" || exit 2
fail=0

run() {
 mkdir "$out/$2" && MDFN_SS_SETTINGS="ss.sh2.idle_skip=$1" "$headless" -q -s "$sys" -S "$out/$2" -f "$((frames + 60))" -d "$frames:$out/$2.state" \
  -k 200:2:10 -k 400:3:10 -k 500:0:200 -o mednafen_stv_autortc=disabled -o mednafen_stv_cpu_cache=data_cb \
  -o mednafen_stv_sound_thread=disabled -o mednafen_stv_sh2_relaxed_sync=enabled "$core" "$3" 2>/dev/null | grep -aoE '(video|audio)=[0-9a-f]+' > "$out/$2.hash"
}

for rom in "$@"; do
 g=$(basename "$rom" .zip)
 run 0 "$g.off" "$rom"
 run 1 "$g.on" "$rom"
 if [ -s "$out/$g.off.state" ] && [ -s "$out/$g.off.hash" ] && cmp -s "$out/$g.off.state" "$out/$g.on.state" && cmp -s "$out/$g.off.hash" "$out/$g.on.hash"; then
  echo "ok   $g"
 else
  echo "FAIL $g"; fail=1
 fi
done
exit $fail
