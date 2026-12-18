#!/system/bin/sh
# usage: ring.sh <experiment file> <seconds>  (root). E23 ring run: opens Lumen with the file, never
# taps, samples dumpsys meminfo (never media.camera), then prints the ring log lines.
. "$(dirname "$0")/lib.sh"
L=/data/local/tmp/lumen_ring.log
install_exp "$1"
am force-stop com.mcjosh.lumen; logcat -c
logcat -v time > $L 2>/dev/null & LP=$!
am start -n com.mcjosh.lumen/.MainActivity >/dev/null
echo "=== $(basename $1)"
t=0
while [ $t -lt $2 ]; do
  sleep 5; t=$((t+5))
  case $t in 8|20) dumpsys meminfo com.mcjosh.lumen | grep -E "TOTAL PSS:|Graphics:|Native Heap:" | tr -s ' ' | sed "s/^/mem t=$t:/";; esac
done
sleep 6
kill $LP
disable_exp
am force-stop com.mcjosh.lumen
grep -E "LumenExp|Lumen  " $L | grep -E "ring|session|FAIL|rror" | sed -E 's/^[0-9-]+ [0-9:.]+ //' | head -60
grep -E "Camera3-Device|CameraDeviceClient|has died|DEAD_OBJECT" $L | grep -v "Process com\." | head -6
