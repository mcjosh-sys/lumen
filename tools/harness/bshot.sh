#!/system/bin/sh
# usage: bshot.sh <experiment file> <shots> [gap s]  (root). Opens Lumen with the file, waits for the
# ring to fill, presses the shutter <shots> times (focus-checked taps), prints the burst lines.
. "$(dirname "$0")/lib.sh"
L=/data/local/tmp/lumen_burst.log
install_exp "$1"
am force-stop com.mcjosh.lumen; logcat -c
logcat -v time > $L 2>/dev/null & LP=$!
am start -n com.mcjosh.lumen/.MainActivity >/dev/null; sleep 5
i=0
while [ $i -lt $2 ]; do
  sh $H/tap.sh 540 2214 || echo "shot $i skipped"
  i=$((i+1)); sleep ${3:-4}
done
sleep 3
kill $LP
disable_exp
am force-stop com.mcjosh.lumen
grep -E "LumenExp|Lumen  " $L | grep -E "burst|ring:|ring pool|FAIL|rror" | sed -E 's/^[0-9-]+ [0-9:.]+ //' | head -30
grep -E "Camera3-Device|CameraDeviceClient|has died|DEAD_OBJECT|FATAL" $L | grep -v "Process com\." | head -6
