#!/system/bin/sh
# usage: run.sh <experiment file> [wait after shutter]  (root). Opens Lumen with the file, presses the
# shutter once and prints the key log lines. The log is streamed to a file during the run: dumping
# the logcat buffer afterwards takes minutes with CHI logging on.
. "$(dirname "$0")/lib.sh"
L=/data/local/tmp/lumen_run.log
install_exp "$1"
am force-stop com.mcjosh.lumen; logcat -c
logcat -v time > $L 2>/dev/null & LP=$!
am start -n com.mcjosh.lumen/.MainActivity >/dev/null; sleep 4
echo "=== $(basename $1)"
ok=0; for i in 1 2 3 4 5; do sh $H/tap.sh 540 2214 2>/dev/null && { ok=1; break; }; sleep 1; done
[ $ok = 1 ] || echo "SKIPPED: Lumen never had focus"
sleep ${2:-5}
kill $LP; sleep 1
grep -E "^[0-9-]+ [0-9:.]+ ./(LumenExp|Lumen) *\(" $L | grep -E "session configured|FAILED|still image|still result|error|fail|timed out|Out of memory|DNG|still on camera|physical|shading|burst" | sed -E 's/^[0-9-]+ [0-9:.]+ //' | head -24
grep -E "Camera3-Device|CameraDeviceClient|has died|DEAD_OBJECT" $L | grep -v "Process com\." | head -4
echo "log: $(wc -c < $L) bytes"
